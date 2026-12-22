/* PPU threads that wait, time out and take turns, as in src/vsh_aot.cpp. Fails when they end up waiting for each other. */
#include "execution_lock.h"

#include <array>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <thread>
#include <utility>
#include <vector>

namespace {

struct Runner {
    std::condition_variable wake;
    int32_t priority{};
    bool blocked{}, woken{};
};

constexpr int32_t ordinary = 1000;
ExecutionLock execution;
std::array<Runner, 6> runners;
std::atomic<uint64_t> steps{};
std::atomic<bool> stop{};
int running{};
std::atomic<bool> spinlock{}; /* as in the guest: whoever finds it taken looks again at once */
bool yield = true;

void update()
{
    int32_t best = ExecutionLock::nobody;
    for (const Runner &runner : runners)
        if (runner.woken)
            best = std::min(best, runner.priority);
    execution.set_best(best);
}

void safe_point(Runner &self)
{
    const int32_t limit = std::min(self.priority, ordinary);
    const bool system = execution.wanted(limit);
    if (!system && !(self.priority >= ordinary && execution.shared()))
        return;
    self.woken = true;
    update();
    system ? execution.give_way(limit) : execution.take_turns();
    self.woken = false;
    update();
    execution.arrived();
}

void run(Runner &self, unsigned seed)
{
    std::mt19937 random(seed);
    std::unique_lock lock(execution.mutex());
    execution.arrived();
    while (!stop) {
        if (++running != 1) {
            std::puts("FAIL two threads ran at once");
            std::_Exit(1);
        }
        ++steps;
        --running;
        const unsigned choice = random() % 8;
        if (choice == 0) { /* wait, mostly until the time is up */
            self.blocked = true;
            const auto until = std::chrono::steady_clock::now() + std::chrono::microseconds(random() % 60);
            while (!self.woken && self.wake.wait_until(lock, until) != std::cv_status::timeout) {}
            self.blocked = false;
            if (std::exchange(self.woken, false)) {
                update();
                execution.arrived();
            }
        } else if (choice == 1) { /* wake another one */
            Runner &other = runners[random() % runners.size()];
            if (other.blocked && !other.woken) {
                other.woken = true;
                other.wake.notify_one();
                update();
            }
        } else if (choice == 2) { /* hold a spinlock across a safe point */
            while (spinlock)
                if (yield)
                    execution.step_aside();
                else if (stop)
                    return;
            spinlock = true;
            safe_point(self);
            spinlock = false;
        } else {
            safe_point(self);
        }
    }
}

}

int main(int argc, char **)
{
    yield = argc < 2; /* any argument shows what happens without yielding */
    std::vector<std::thread> threads;
    for (size_t i = 0; i < runners.size(); ++i)
        runners[i].priority = i ? ordinary + static_cast<int32_t>(i) : 500;
    for (size_t i = 0; i < runners.size(); ++i)
        threads.emplace_back(run, std::ref(runners[i]), static_cast<unsigned>(i));
    uint64_t before = 0;
    for (int i = 0; i < 20; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
        const uint64_t now = steps;
        if (now == before) {
            std::printf("FAIL all threads wait for each other after %llu steps\n", static_cast<unsigned long long>(now));
            std::fflush(stdout);
            std::_Exit(1);
        }
        before = now;
    }
    std::printf("ok   %llu steps without a deadlock\n", static_cast<unsigned long long>(before));
    std::fflush(stdout);
    std::_Exit(0);
}
