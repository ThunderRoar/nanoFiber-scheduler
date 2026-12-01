// Proves the guard page actually does its job, i.e. that blowing a fiber stack
// faults instead of scribbling over whatever is underneath it.
//   ./guard_test maps      - show the guard page in /proc/self/maps
//   ./guard_test overflow  - recurse until it blows up (exit 0 = contained)

#include "fiber_system.hpp"
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unistd.h>

namespace {

uint8_t *g_guard_begin = nullptr;
uint8_t *g_guard_end = nullptr;
volatile int g_sink = 0;

void write_str(const char *s) {
    ssize_t n = ::write(STDOUT_FILENO, s, std::strlen(s));
    (void)n;
}

void segv_handler(int, siginfo_t *info, void *) {
    auto *addr = static_cast<uint8_t *>(info->si_addr);
    const bool in_guard = (addr >= g_guard_begin && addr < g_guard_end);
    write_str(in_guard ? "RESULT: SIGSEGV with fault address INSIDE the guard page -> "
                         "overflow was contained\n"
                       : "RESULT: SIGSEGV but fault address is OUTSIDE the guard page\n");
    _exit(in_guard ? 0 : 2);
}

// ~1 KiB per frame and both ends touched, so it can't stride over a 4 KiB guard.
// Note pad is read AFTER the recursive call, deliberately. Put the call last
// and it's a tail call, which -O3 flattens into a one-frame loop that never
// overflows, and then the test cheerfully reports "no guard page" on a build
// that has one. Took a while to spot.
void burn(int depth) {
    volatile uint8_t pad[1024];
    pad[0] = static_cast<uint8_t>(depth);
    pad[sizeof(pad) - 1] = static_cast<uint8_t>(depth);
    if (depth > 0) burn(depth - 1);
    g_sink = g_sink + pad[0] + pad[sizeof(pad) - 1];
}

void install_handler() {
    // Handler needs its own stack, the fiber's is the thing that just ran out
    static char altstack[64 * 1024];
    stack_t ss{};
    ss.ss_sp = altstack;
    ss.ss_size = sizeof(altstack);
    ss.ss_flags = 0;
    if (sigaltstack(&ss, nullptr) != 0) std::perror("sigaltstack");

    struct sigaction sa {};
    sa.sa_sigaction = segv_handler;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGSEGV, &sa, nullptr) != 0) std::perror("sigaction");
    if (sigaction(SIGBUS, &sa, nullptr) != 0) std::perror("sigaction");
}

void show_maps() {
    std::printf("Guard page for this 64 KiB fiber stack:\n  %p - %p  (%zu bytes)\n\n", static_cast<void *>(g_guard_begin), static_cast<void *>(g_guard_end), static_cast<std::size_t>(g_guard_end - g_guard_begin));
    std::printf("From /proc/self/maps ('---p' means no access):\n");

    char want[32];
    std::snprintf(want, sizeof(want), "%lx", static_cast<unsigned long>(reinterpret_cast<uintptr_t>(g_guard_begin)));

    FILE *f = std::fopen("/proc/self/maps", "r");
    if (!f) {
        std::perror("fopen");
        return;
    }
    char line[512];
    while (std::fgets(line, sizeof(line), f))
        if (std::strstr(line, want)) std::printf("  %s", line);
    std::fclose(f);
}

}  // namespace

int main(int argc, char **argv) {
    const bool do_overflow = (argc > 1 && std::string(argv[1]) == "overflow");

    Scheduler::get().spawn([do_overflow] {
        const FiberStack &st = Scheduler::get().current()->stack();
        g_guard_begin = st.guard_begin();
        g_guard_end = st.guard_end();

        if (!do_overflow) {
            show_maps();
            return;
        }
        install_handler();
        std::printf("recursing to overflow a %zu KiB fiber stack...\n", st.usable() / 1024);
        std::fflush(stdout);
        burn(4096);
        write_str("RESULT: overflow did NOT fault -- there is no guard page\n");
        _exit(3);
    });

    Scheduler::get().yield();
    return 0;
}
